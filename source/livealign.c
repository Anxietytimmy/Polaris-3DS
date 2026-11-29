#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "settings.h"
#include "autoalign.h"
#include "layout.h"
#include "workers.h"
#include "livealign.h"

typedef struct {
    // Frame copies
    u16 *left, *right;       
    int w, h;
    // Which camera is Left when measured
    bool swapLR;              
    float focal, baseline;
    AlignResult res;         
} LiveJob;


static LiveJob job;
static int jobCore = -1;      
static u64 lastStart = 0;

// If on N3DS use core 2, if on O3DS use Core1
static int pickCore(void)
{
    if (workersHasCore(2)) return 2;
    if (workersHasCore(1)) return 1;
    return -1;
}

bool liveAlignAvailable(void) { return pickCore() >= 0; }

static void measure(void *arg)
{
    LiveJob *j = (LiveJob *)arg;
    j->res = runAutoAlign(j->left, j->right, j->w, j->h, j->focal, j->baseline);
}

void liveAlignCancel(void)
{
    if (jobCore < 0) return;
    workersWait(jobCore);
    jobCore = -1;
}

bool liveAlignUpdate(Settings *s, const u16 *left, const u16 *right, bool active, char *msg, size_t msgSize)
{
    bool changed = false;

    
    if (jobCore >= 0 && !workersBusy(jobCore)) {
        workersWait(jobCore);   
        jobCore = -1;
        if (active && job.swapLR == s->swapLR) {
            if (job.res.ok) {
                layoutApplyAlign(s, &job.res, (float)job.w, true);
                float dx = job.res.dx * view.camW / job.w;
                if (dx > 0.5f) snprintf(msg, msgSize, " Live align: %.0fpx ~%.1fm", dx, job.focal * job.baseline / job.res.dx / 1000.0f);
                else           snprintf(msg, msgSize, " Live align: %.0fpx (far)", dx);
                changed = true;
            } else {
                // Not enough detail
                snprintf(msg, msgSize, "%s", job.res.msg);   
            }
        }
    }

    // Start next alignment
    if (!active || jobCore >= 0 || !left || !right) return changed;
    int core = pickCore();
    if (core < 0) return changed;
    u64 now = osGetTime();
    // If N3DS, sample more often
    if (now - lastStart < (core == 2 ? LIVE_ALIGN_MS_N3DS : LIVE_ALIGN_MS)) return changed;



    if (!job.left) {
        job.left  = malloc((size_t)MAX_CAM_W * MAX_CAM_H * 2);
        job.right = malloc((size_t)MAX_CAM_W * MAX_CAM_H * 2);
        if (!job.left || !job.right) {
            free(job.left); free(job.right);
            job.left = job.right = NULL;
            return changed;
        }
    }
    int w = (int)view.camW, h = (int)view.camH;
    size_t bytes = (size_t)w * h * 2;
    // Written by the camera, drop stale lines
    GSPGPU_InvalidateDataCache(left, bytes);
    GSPGPU_InvalidateDataCache(right, bytes);
    memcpy(job.left, left, bytes);
    memcpy(job.right, right, bytes);
    GSPGPU_FlushDataCache(job.left, bytes);
    GSPGPU_FlushDataCache(job.right, bytes);

    job.w = w; job.h = h;
    job.swapLR = s->swapLR;
    job.focal = focalPx();
    job.baseline = layoutBaseLineMm();
    jobCore = workersStart(core, measure, &job);
    lastStart = now;
    return changed;
}

void liveAlignExit(void)
{
    liveAlignCancel();
    free(job.left);
    free(job.right);
    job.left = job.right = NULL;
}
