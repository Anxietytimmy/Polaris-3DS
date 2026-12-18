#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <malloc.h>
#include "framerec.h"

extern u32 __ctru_heap_size;

static u16 *frames[REC_MAX_FRAMES];
static bool inLinear[REC_MAX_FRAMES];
static int count = 0;
static bool active = false;
static RecSetup su;
static u64 tFirst = 0, tLast = 0;
static u32 tms[REC_MAX_FRAMES];
static u8 cams [REC_MAX_FRAMES];
static char why[40] = "";

static void *reserve = NULL;

static size_t frameBytes(void) { return (size_t)su.w * su.h * 2 * (su.both ? 2 : 1); }

// Free heap able to actually be given out
static size_t heapFree(void)
{
    struct mallinfo mi = mallinfo();
    size_t untouched = (size_t)__ctru_heap_size > (size_t)mi.arena ? (size_t)__ctru_heap_size - (size_t)mi.arena : 0;
    return untouched + (size_t)mi.fordblks;
}

void recClear(void)
{
    for (int i = 0; i < count; i++) {
        if (inLinear[i]) linearFree(frames[i]);
        else free(frames[i]);
    }
    count = 0;
    active = false;
    free(reserve);
    reserve = NULL;
}

bool recStart(const RecSetup *setup)
{
    recClear();
    su = *setup;
    why[0] = '\0';
    tFirst = tLast = 0;
    reserve = malloc(REC_RESERVE_BYTES);
    if (!reserve) { snprintf(why, sizeof why, "no free RAM"); return false; }
    active = true;
    return true;
}

void recStop(const char *reason)
{
    if (!active) return;
    active = false;
    snprintf(why, sizeof why, "%s", reason ? reason : "");
    free(reserve);
    reserve = NULL;
}

bool recActive(void) { return active; }

static bool addFrame(const u16 *left, const u16 *right, int cam)
{
    if (!active) return false;
    size_t one = (size_t)su.w * su.h * 2, bytes = frameBytes();
    if (count >= REC_MAX_FRAMES)                
    { recStop("frame limit"); return false; }
    u16 *f = malloc(bytes);
    bool lin = false;
    // Once heap gets full, keep going into linear
    if (!f && linearSpaceFree() >= bytes + REC_LINEAR_RESERVE){
        f = linearAlloc(bytes);
        lin = true;
    }
    if (!f) {
        char r[40];
        snprintf(r, sizeof r, "full, ~%luMB free", (unsigned long)((heapFree() + linearSpaceFree()) >> 20));
        recStop(r);
        return false;
    }

    GSPGPU_InvalidateDataCache(left, (u32)one);
    memcpy(f, left, one);
    if (su.both && right) {
        GSPGPU_InvalidateDataCache(right, (u32)one);
        memcpy(f + (size_t)su.w * su.h, right, one);
    } else if (su.both) {
        memset(f + (size_t)su.w * su.h, 0, one);
    }
    inLinear[count] = lin;
    cams[count] = (u8)cam;
    frames[count++] = f;
    tLast = osGetTime();
    if (count == 1) tFirst = tLast;
    tms[count - 1] = (u32)(tLast - tFirst);
    return true;
}

bool recAdd(const u16 *left, const u16 *right) { return addFrame(left, right, 0); }
bool recAddCam(const u16 *frame, int cam) { return addFrame(frame, NULL, cam ? 1 : 0); }

int recCount(void) { return count; }
int recCam(int i) { return (i >= 0 && i < count) ? cams[i] : 0; }
const RecSetup *recSetup(void) { return &su; }
const u16 *recLeft(int i)  { return (i >= 0 && i < count) ? frames[i] : NULL; }
const u16 *recRight(int i) { return (i >= 0 && i < count && su.both) ? frames[i] + (size_t)su.w * su.h : NULL; }
size_t recBytes(void) { return (size_t)count * frameBytes(); }
u32 recTimeMs(int i) { return (i >= 0 && i < count) ? tms[i] : 0; }


void recStatusText(char *out, size_t n)
{
    float secs = (float)(tLast - tFirst) / 1000.0f;
    float fps = (count > 1 && secs > 0.0f) ? (float)(count - 1) / secs : 0.0f;
    float mb = (float)recBytes() / (1024.0f * 1024.0f);
    if (active) snprintf(out, n, " Recording %d  %.1f MB  %.1f fps", count, mb, fps);
    else        snprintf(out, n, " Recorded %d (%s)  %.1f fps", count, why[0] ? why : "stopped", fps);
}
