// So the 3DS camera service is kinda garbage.
// To deal with that, I spent money to get the last 3DS model I was missing and then dumped I2C Registers on every singel one
// So now, shockingly, we have manual shutter/gain, and also an extremely cursed way of getting real 60fps 

#include "camregs.h"
#include "camgate.h"
#include "campump.h"

#define R_SHUTTER 0x3012     // in lines
#define R_FRAME 0x300A       // length in lines
#define R_FINE 0x3014        // rest of a line
#define R_GREEN1 0x3056      // R+B+G2
#define V_GAMMA 0xAB37       // 3 follows light, 1 locks to one curve
#define V_SEQ 0xA102         // Automatic camera adjustments, can cause issues when manual control is used
#define V_CMD 0xA103         // 6 and 5 load a new sensor mode, 0 once done

// Picture size, Window on sensor, Rows to skip, frame/line length, crop
#define NMODE 13
static const u16 MODE_VARS[NMODE] = { 0x2703, 0x2705, 0x270D, 0x270F, 0x2711, 0x2713, 0x2717, 0x271F, 0x2721, 0x2739, 0x273B, 0x273D, 0x273F };

static Handle regH;
// Outer 1, innter, outer 2
static struct {
    u16 meter[4], want[4];
    float trim[4];
    u16 lines;               // metered shutter
    u16 sent[5];             // current shutter
    u16 mode[NMODE], fine, fast;
    bool saved;              // still in a fast mode
    bool quiet;              // V_SEQ, controlled manually
} cam[3];
static u32 used;             // cameras in use
static int lead;             // whose light counts
static u16 meterLines, wantLines;
static float meterMul, gainMul;

#define EACH(c, sel) for (int c = 0; c < 3; c++) if ((sel) & 1u << c)

// Camera buffers can be busy, so instead cache data for one frame.
#define QUIET_US 1500
#define SLOWEST_US 6000
typedef struct { u32 header; u16 sel, addr, data; } RegCall;
static RegCall queue[24];
static int queued, queueAt;
static LightLock queueLock;
static u32 slowest;              // longest call yet
static bool failed;              // Failed write
static bool still;               // black level is off as well
static u32 resets;
enum { CHECK_IDLE = -2, CHECK_ASKED = -1 };
static volatile int check = CHECK_IDLE;   // or the result

static bool sendCall(const RegCall *q, u16 *read)
{
    u64 t0 = svcGetSystemTick();
    u32 *c = getThreadCommandBuffer();
    c[0] = q->header; c[1] = q->sel; c[2] = q->addr; c[3] = q->data;
    bool ok = R_SUCCEEDED(svcSendSyncRequest(regH)) && R_SUCCEEDED(c[1]);
    if (ok && read) *read = (u16)c[2];
    u32 us = (u32)((svcGetSystemTick() - t0) / CPU_TICKS_PER_USEC);
    if (us > slowest) slowest = us < SLOWEST_US ? us : SLOWEST_US;
    return ok;
}
static bool call(u32 header, u32 sel, u16 addr, u16 data, u16 *read)
{
    camGateWait(QUIET_US);
    RegCall q = { header, (u16)sel, addr, data };
    return sendCall(&q, read);
}
static bool rd(int c, u16 a, u16 *v) { return call(0x2F0080, 1u << c, a, 0, v); }
static bool wr(int c, u16 a, u16 v) { return call(0x2D00C0, 1u << c, a, v, NULL); }
static bool rdVar(int c, u16 a, u16 *v) { return call(0x300080, 1u << c, a, 0, v); }
static bool wrVar(int c, u16 a, u16 v) { return call(0x2E00C0, 1u << c, a, v, NULL); }

void camRegsInit(void)
{
    LightLock_Init(&queueLock);
    // Errors if the service is missing or full
    srvSetBlockingPolicy(true); 
    if (R_FAILED(srvGetServiceHandle(&regH, "cam:c"))) regH = 0;
    srvSetBlockingPolicy(false);
}
void camRegsExit(void)
{
    if (regH) svcCloseHandle(regH);
    regH = 0;
}
bool camRegsReady(void) { return regH != 0; }

// gain in 1/32, closest thing we can get to ISO
// Low 6b, * 1/2/4/8 by bits 6-7, times 9-1 bits
static u32 gainOf(u16 c) { return (u32)(c & 63) * (1u << (c >> 6 & 3)) * (c >> 9 & 7); }
static u16 gainCode(u32 g)
{
    u32 digital = 1, stage = 0;
    if (g < 32) g = 32;
    while (g > 63 * 8 && digital < 4) { g = (g + 1) / 2; digital *= 2; }
    while (g > 63 && stage < 3) { g = (g + 1) / 2; stage++; }
    return (u16)(digital << 9 | stage << 6 | (g > 63 ? 63 : g));
}

bool camRegsMeter(u32 sel, u32 first)
{
    used = sel;
    meterMul = 1.0f;
    bool ok = true;
    EACH(c, sel) {
        ok = ok && rd(c, R_SHUTTER, &cam[c].lines) && cam[c].lines > 0;
        if (first & 1u << c) { lead = c; meterLines = cam[c].lines; }
        for (int i = 0; i < 4 && ok; i++) {
            ok = rd(c, (u16)(R_GREEN1 + 2 * i), &cam[c].meter[i]) && gainOf(cam[c].meter[i]) > 0;
            cam[c].trim[i] = 1.0f;
        }
    }
    return ok;
}

// Send register configuration now, used to remove random snaps to automatic values
static void sendNow(void)
{
    if (pumpOn()) return;
    for (; queueAt < queued; queueAt++) { camGateWait(QUIET_US); failed |= !sendCall(&queue[queueAt], NULL); }
    queued = queueAt = 0;
}

// Once everything is in use, set gamma 0, only send changes
static void writeCams(u16 gamma)
{
    LightLock_Lock(&queueLock);
    queued = queueAt = 0;
    check = CHECK_IDLE;   
    EACH(c, used) {
        const u16 sel = (u16)(1u << c);
        // Random flickers can cause frames to drop at higher rates
        if (gamma) {
            queue[queued++] = (RegCall){ 0x2E00C0, sel, V_SEQ, gamma == 1 ? 8 : 10 };
            cam[c].quiet = true;
            still = false;
        }
        if (gamma) queue[queued++] = (RegCall){ 0x2E00C0, sel, V_GAMMA, gamma };
        for (int k = 0; k < 5; k++) {
            const int i = (k + 4) % 5;
            const u16 v = i == 4 ? wantLines : cam[c].want[i];
            if (!gamma && v == cam[c].sent[i]) continue;
            queue[queued++] = (RegCall){ 0x2D00C0, sel, i == 4 ? R_SHUTTER : (u16)(R_GREEN1 + 2 * i), v };
            cam[c].sent[i] = v;
        }
    }
    sendNow();
    LightLock_Unlock(&queueLock);
}

// Hold black level configs throughout using high frame rate modes, same for gamma but only once
static void holdStill(void)
{
    still = true;
    LightLock_Lock(&queueLock);
    queued = queueAt = 0;
    EACH(c, used) if (cam[c].saved) queue[queued++] = (RegCall){ 0x2E00C0, (u16)(1u << c), V_SEQ, 0 };
    sendNow();
    LightLock_Unlock(&queueLock);
}

bool camRegsBusy(void) { return __atomic_load_n(&queued, __ATOMIC_ACQUIRE) != 0; }


static void writeAll(u16 gamma)
{
    // Hold colors set by WB
    EACH(c, used) {
        for (int i = 0; i < 4; i++) cam[c].want[i] = gainCode((u32)(gainOf(cam[lead].meter[i]) * gainMul * cam[c].trim[i] + 0.5f));
    }
    writeCams(gamma);
}

void camRegsSet(u32 us, u32 iso, bool slowClock, u32 maxLines)
{
    // 842 clocks a line at 13.08MHz, 843 at 8.9MHz
    const u32 line = slowClock ? 9475 : 6435;
    u32 lines = us ? (us * 100 + line / 2) / line : meterLines;
    // frame over 30 drops to 29.8
    if (!slowClock && lines > 510 && lines < 525) lines = 510;
    if (maxLines && lines > maxLines) lines = maxLines;
    wantLines = (u16)(lines < 1 ? 1 : lines);
    gainMul = iso ? iso * 0.32f / gainOf(cam[lead].meter[0]) : us ? meterMul : meterMul * meterLines / wantLines;
    writeAll(1);
}

void camRegsTrimMetered(void)
{
    EACH(c, used) for (int i = 0; i < 4; i++) {
        float t = (float)gainOf(cam[c].meter[i]) * cam[c].lines / ((float)gainOf(cam[lead].meter[i]) * meterLines);
        cam[c].trim[i] = t < 0.6f ? 0.6f : t > 1.6f ? 1.6f : t;
    }
}

void camRegsTrim(u32 sel, const float *mul)
{
    static const u8 CH[4] = { 1, 2, 0, 1 };   // register order
    EACH(c, sel & used) for (int i = 0; i < 4; i++) {
        float t = cam[c].trim[i] * mul[CH[i]];
        cam[c].trim[i] = t < 0.6f ? 0.6f : t > 1.6f ? 1.6f : t;
    }
    writeAll(0);
}

bool camRegsLight(float mul, u32 maxLines)
{
    // The longest shutter these cameras will allow is around 1000ms, longer just crashes
    float unit = 32.0f / gainOf(cam[lead].meter[0]), light = wantLines * gainMul * mul, lines = light / unit;
    if (lines > maxLines) lines = maxLines;
    u16 was = wantLines;
    float g = gainMul;
    wantLines = (u16)(lines < 1.0f ? 1.0f : lines);
    gainMul = light / wantLines;
    if (gainMul > 16 * unit) gainMul = 16 * unit;
    if (gainMul < unit) gainMul = unit;
    meterLines = wantLines;
    meterMul = gainMul;
    if (wantLines == was && gainMul > g * 0.99f && gainMul < g * 1.01f) return false;
    writeAll(0);
    return true;
}

// One register lookup per frame. Checking all is too much for 16,6ms
static int lookAt, lookReg, lookFound;
static void lookStart(void) { lookAt = lookReg = 0; lookFound = failed ? CAM_REWRITTEN : CAM_FINE; }
static int look(bool wait)
{
    bool asked = false;
    for (; lookAt < 3; lookAt++) {
        const int c = lookAt;
        if (!(used & 1u << c)) continue;
        const u16 sel = (u16)(1u << c);
        const RegCall q[4] = { { 0x2F0080, sel, R_SHUTTER, 0 }, { 0x2F0080, sel, R_GREEN1, 0 }, { 0x300080, sel, V_GAMMA, 0 }, { 0x300080, sel, MODE_VARS[7], 0 } };
        const u16 want[4] = { wantLines, cam[c].want[0], 1, cam[c].fast };
        while (lookReg < (cam[c].saved ? 4 : 3)) {
            u16 now;
            if (wait) camGateWait(QUIET_US);
            else if (asked || !camGateQuiet(QUIET_US + slowest)) return CHECK_ASKED;
            asked = true;
            const int i = lookReg++;
            if (!sendCall(&q[i], &now) || now == want[i]) continue;
            if (i == 3) { resets++; return CAM_LOST; }
            if (lookFound == CAM_FINE) resets++;
            lookFound = CAM_REWRITTEN;
        }
        lookReg = 0;
    }
    failed = false;
    return lookFound;
}

u32 camRegsResets(void) { return resets; }
bool camRegsWrong(void) { return check > CAM_FINE; }

int camRegsCheck(void)
{
    if (!pumpOn()) lookStart();
    int found = pumpOn() ? check : look(true);
    if (found == CHECK_ASKED || camRegsBusy()) return CAM_FINE;
    if (found == CAM_REWRITTEN) writeCams(1);
    else if (found == CAM_FINE && !still) holdStill();
    lookStart();
    check = pumpOn() ? CHECK_ASKED : CHECK_IDLE;
    return found < 0 ? CAM_FINE : found;
}

// One longer frame offsets the next
static volatile int nudge = 0;   
static u16 nudgeFrame, longer;
static int nudgePort;
bool camRegsNudge(int lines) { if (!regH || nudge) return false; nudge = lines; return true; }
bool camRegsNudging(void) { return nudge != 0; }

void camRegsService(int port)
{
    if (nudge && port >= 0) {
        // Set at least one frame after the next 
        if ((nudge < 0 && port != nudgePort) || !camGateQuiet(QUIET_US + slowest)) return;
        nudgePort = port;
        RegCall q = { 0x2F0080, SELECT_OUT2, R_FRAME, 0 };
        u16 now;
        if (!sendCall(&q, &now)) { if (nudge > 0) nudge = 0; return; }
        q.header = 0x2D00C0;
        if (nudge > 0) {
            nudgeFrame = now;
            q.data = longer = (u16)(now + nudge);
            nudge = sendCall(&q, NULL) ? -1 : 0;
        } else {
            q.data = nudgeFrame;
            if (now != longer || sendCall(&q, NULL)) nudge = 0;
        }
        return;
    }
    if (!queued && check != CHECK_ASKED) return;
    LightLock_Lock(&queueLock);
    while (queueAt < queued && camGateQuiet(QUIET_US + slowest)) failed |= !sendCall(&queue[queueAt++], NULL);
    if (queueAt >= queued) {
        __atomic_store_n(&queued, 0, __ATOMIC_RELEASE);
        queueAt = 0;
        if (check == CHECK_ASKED) check = look(false);
    }
    LightLock_Unlock(&queueLock);
}

void camRegsRelease(void)
{
    wantLines = meterLines;
    EACH(c, used) for (int i = 0; i < 4; i++) cam[c].want[i] = cam[c].meter[i];
    writeCams(3);
    // Once everything is reset, start auto esposure
    for (int i = 0; i < 50 && camRegsBusy() && pumpOn(); i++) svcSleepThread(2000000LL);
    check = CHECK_IDLE;
}

// Write given mode registers
static bool writeMode(int c, const u16 *v)
{
    bool ok = true;
    u16 now;
    for (int i = 0; i < NMODE; i++) ok &= wrVar(c, MODE_VARS[i], v[i]);
    for (int i = 0; i < NMODE; i++) ok &= rdVar(c, MODE_VARS[i], &now) && now == v[i];
    for (u16 cmd = 6; cmd >= 5; cmd--) {
        ok &= wrVar(c, V_CMD, cmd);
        now = 1;
        for (int k = 0; k < 100 && ok; k++) {
            if (!rdVar(c, V_CMD, &now) || !now) break;
            svcSleepThread(5000000LL);
        }
        ok &= !now;
    }
    return ok;
}

bool camRegsMode(u32 sel, const FastOpt *f, int frame)
{
    bool ok = true;
    check = CHECK_IDLE;
    EACH(c, sel) {
        if (!cam[c].saved) {
            for (int i = 0; i < NMODE; i++) if (!rdVar(c, MODE_VARS[i], &cam[c].mode[i])) return false;
            if (!rd(c, R_FINE, &cam[c].fine)) return false;
            cam[c].saved = true;
        }
        cam[c].fast = (u16)frame;
        const u16 w = f->size.w, h = f->size.h;
        const u16 v[NMODE] = { w, h, f->top, 0, f->bottom, 647, (u16)((cam[c].mode[6] & 3) | f->rows), (u16)frame, 842, 0, (u16)(w - 1), 0, (u16)(h - 1) };
        ok = ok && writeMode(c, v) && wr(c, R_FINE, 0x6B);
    }
    return ok;
}

void camRegsModeBack(void)
{
    queued = queueAt = 0;   
    nudge = 0;
    check = CHECK_IDLE;
    EACH(c, 7) {
        u16 now[2];
        if (cam[c].quiet && rdVar(c, V_SEQ, &now[0]) && wrVar(c, V_SEQ, now[0] | 10) && wrVar(c, V_GAMMA, 3)) cam[c].quiet = false;
        if (!cam[c].saved) continue;
        bool there = rdVar(c, MODE_VARS[7], &now[0]) && rdVar(c, MODE_VARS[1], &now[1]) && now[0] == cam[c].mode[7] && now[1] == cam[c].mode[1];
        if (there || (writeMode(c, cam[c].mode) && wr(c, R_FINE, cam[c].fine))) cam[c].saved = false;
    }
}
