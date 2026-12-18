// Pure dementia
// So normally, both cameras are synced together, but this time we'll deliberately offset them by half a frame.
// The main goal is trying to get a pseudo 60fps mode, but in theory a faster refresh for low light is possible.

#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "hfr.h"

#define HFR_SAMPLES 30 
// Allowed % of a frame before a restart
#define HFR_WINDOW 0.10f
#define HFR_MAX_TRIES 8
// Ignore frames after this time once a restart is called
#define HFR_SETTLE_MS 400
#define TICKS_MS ((double)CPU_TICKS_PER_MSEC)
#define NOMINAL_TICKS (TICKS_MS * 1000.0/ 30.0)

// Arrival time of the last camera frame
static u64 lastArr[2];
// Cam1 frame period from arrival 
static double perT;
// Cam1 earliest arrival beat
static double refT;
static float samples[HFR_SAMPLES];
static int nSamples;
static bool sampleVsync;
static float arrPhase = -1.0f;
static s64 rawP, rawGap;
// Last vsync
static s64 lastVs1, preVs1;  
static u64 settleUntil;

static bool haveMean;
static float meanPhase, spread;
static bool inWindow;

static int tries;
static float shift = 0.5f;   
// result of retimes
static bool awaiting;
static bool checkCam1;
// Re times Cam1 continued running, out of checked
static int cam1Kept, cam1Checked; 
static bool gaveUp;
static float tryLog[HFR_MAX_TRIES + 1];
static int nLog;
static Result actOff, actOn;

static bool steady;
static u64 steadySince;
static float steadyMin, steadyMax;

static float wrap01(float v) { v = fmodf(v, 1.0f); return v < 0.0f ? v + 1.0f : v; }
static float wrapHalf(float v) { v = wrap01(v + 0.5f); return v - 0.5f; }   
static double periodMs(void) { return perT > 0.0 ? perT / TICKS_MS : 1000.0 / 30.0; }

void hfrReset(u64 now)
{
    lastArr[0] = lastArr[1] = 0;
    perT = refT = 0.0;
    nSamples = 0;
    arrPhase = -1.0f;
    rawP = rawGap = lastVs1 = preVs1 = 0;
    settleUntil = now + (u64)(HFR_SETTLE_MS * TICKS_MS);
    haveMean = inWindow = false;
    tries = 0;
    shift = 0.5f;
    awaiting = checkCam1 = false;
    cam1Kept = cam1Checked = 0;
    gaveUp = false;
    nLog = 0;
    actOff = actOn = 0;
    steady = false;
}

// Window mean, 1st sample so 0.98-0.02 avg to 0
static void finishWindow(u64 tick)
{
    float ref = samples[0], sum = 0.0f, mn = 0.0f, mx = 0.0f;
    for (int i = 0; i < nSamples; i++) {
        float d = wrapHalf(samples[i] - ref);
        sum += d;
        if (d < mn) mn = d;
        if (d > mx) mx = d;
    }
    meanPhase = wrap01(ref + sum / nSamples);
    spread = mx - mn;
    haveMean = true;
    nSamples = 0;
    inWindow = fabsf(meanPhase - 0.5f) <= HFR_WINDOW;

    if (awaiting) {
        if (nLog < HFR_MAX_TRIES + 1) tryLog[nLog++] = meanPhase;
        shift = wrap01(shift + (0.5f - meanPhase));
        awaiting = false;
    }
    if (inWindow) {
        if (!steady) { steady = true; steadySince = tick; steadyMin = steadyMax = meanPhase; }
        if (meanPhase < steadyMin) steadyMin = meanPhase;
        if (meanPhase > steadyMax) steadyMax = meanPhase;
    } else {
        steady = false;
        if (tries >= HFR_MAX_TRIES) gaveUp = true;
    }
}

void hfrFrame(int port, u64 tick)
{
    if (port == 0) {
        if (lastArr[0]) {
            double d = (double)(tick - lastArr[0]);
            if (d > NOMINAL_TICKS * 0.6 && d < NOMINAL_TICKS * 1.6) perT = perT > 0.0 ? perT * 0.9 + d * 0.1 : d;
        }
        lastArr[0] = tick;
        // Follow earliest arrival/ jump to an earlier one
        if (refT == 0.0 || perT <= 0.0) refT = (double)tick;
        else {
            double beat = refT + perT * floor(((double)tick - refT) / perT + 0.5);
            double err = (double)tick - beat;
            refT = err < 0.0 ? beat + err : beat + err * 0.05;
        }
        return;
    }

    // Camera 2: arrival based phase 
    if (lastArr[0] && perT > 0.0) {
        double g = (double)(tick - lastArr[0]);
        arrPhase = g < perT * 1.5 ? wrap01((float)(g / perT)) : -1.0f;
    }
    lastArr[1] = tick;
    if (tick < settleUntil) return;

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
            lastVs1 = la;
            if (checkCam1 && preVs1) {
                float beats = (float)((double)(la - preVs1) / (double)p);
                if (fabsf(wrapHalf(beats)) < 0.1f) cam1Kept++;
                cam1Checked++;
                checkCam1 = false;
            }
        }
    }
    if (phase >= 0.0f) sampleVsync = true;
    else if (arrPhase >= 0.0f) { phase = arrPhase; sampleVsync = false; }
    else return;

    samples[nSamples++] = phase;
    if (nSamples >= HFR_SAMPLES) finishWindow(tick);
}

bool hfrWantRetime(void)
{
    return haveMean && !inWindow && !awaiting && !gaveUp && tries < HFR_MAX_TRIES && perT > 0.0;
}

u64 hfrRetimeTarget(u64 now)
{
    // Start
    if (!nLog) tryLog[nLog++] = meanPhase;   
    preVs1 = lastVs1;
    if (perT <= 0.0 || refT == 0.0) return now;
    // Next shift point through cam1 frame, at 3ms
    double t = refT + shift * perT;
    double minT = (double)now + 3.0 * TICKS_MS;
    if (t < minT) t += ceil((minT - t) / perT) * perT;
    return (u64)t;
}

void hfrRetimed(u64 now, Result off, Result on)
{
    actOff = off;
    actOn = on;
    tries++;
    awaiting = true;
    checkCam1 = true;
    haveMean = false;
    steady = false;
    nSamples = 0;
    settleUntil = now + (u64)(HFR_SETTLE_MS * TICKS_MS);
}

void hfrStatusText(char *out, size_t n)
{
    double pm = periodMs();
    if (!haveMean) {
        if (tries) snprintf(out, n, " HFR: re-timed camera 2 (try %d), measuring...", tries);
        else snprintf(out, n, " HFR: measuring camera timing...");
    } else if (gaveUp) {
        snprintf(out, n, " HFR: gap %.1f ms, gave up after %d tries", meanPhase * pm, tries);
    } else {
        snprintf(out, n, " HFR: gap %.1f ms (%d%% of a frame) %s", meanPhase * pm, (int)(meanPhase * 100.0f + 0.5f),
                 inWindow ? "ok" : "off");
    }
}

void hfrInfoText(char *out, size_t n)
{
    size_t len = 0;
    double pm = periodMs();
    #define ADD(...) do { if (len < n) len += snprintf(out + len, n - len, __VA_ARGS__); } while (0)
    // One fact per line, the Info page has room for 10
    if (haveMean) {
        ADD("Gap %.1f ms of %.1f ms (%s)\n", meanPhase * pm, pm, sampleVsync ? "vsync" : "arrival");
        ADD("Spread %.1f ms, %s\n", spread * pm, inWindow ? "in range" : "out of range");
    } else {
        ADD("Gap: measuring...\n");
    }
    if (arrPhase >= 0.0f) ADD("Arrival gap %.1f ms\n", arrPhase * pm);
    ADD("Vsync raw P %lld, gap %lld\n", (long long)rawP, (long long)rawGap);
    ADD("Tries %d:", tries);
    for (int i = 0; i < nLog; i++) ADD(" %.2f", tryLog[i]);
    ADD("\n");
    ADD("Camera 1 kept running %d of %d\n", cam1Kept, cam1Checked);
    if (tries && (R_FAILED(actOff) || R_FAILED(actOn))) ADD("Activate errors %08lX %08lX\n", (unsigned long)actOff, (unsigned long)actOn);
    if (steady) ADD("Steady %lu s, %.1f .. %.1f ms\n", (unsigned long)((svcGetSystemTick() - steadySince) / (u64)CPU_TICKS_PER_MSEC / 1000),
                    steadyMin * pm, steadyMax * pm);
    if (gaveUp) ADD("Gave up after %d tries\n", tries);
    #undef ADD
}

