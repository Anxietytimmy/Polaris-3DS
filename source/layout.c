#include <3ds.h>
#include <stdio.h>
#include <string.h>
#include <math.h>
#include "settings.h"
#include "autoalign.h"
#include "layout.h"

// I'm tired
// Now in an additonal attemp to make this shit not insane, again.
// Moving the camera calibration to its own file

// Calibration data, any bullshit can be adjusted manually
static CAMU_StereoCameraCalibrationData cal;
static bool calOk = false;
static float baselineMm = 35.0f; // Base distance between outer cameras
static float aovDeg = 65.0f; // Diagonal FOV
static float calFocalPx = 0.0f; // Focal length in pixels 

void layoutLoadCalibration(void)
{
    memset(&cal, 0, sizeof cal);
    calOk = R_SUCCEEDED(CAMU_GetStereoCameraCalibrationData(&cal)) && cal.imageWidth > 0;
    if (!calOk) return;
    if (cal.distanceCameras > 20.0f && cal.distanceCameras < 60.0f) baselineMm = cal.distanceCameras;
    if (cal.angleOfViewLeft > 30.0f && cal.angleOfViewLeft < 90.0f) aovDeg = cal.angleOfViewLeft;
    // Calculate focal lenghts
    if (cal.distanceToChart > 50.0f && fabsf(cal.translationX) > 1.0f) calFocalPx = fabsf(cal.translationX) * cal.distanceToChart / baselineMm;
}

// Geomentry
// To blend both of the images together.
// The canvas contains the left camera data while the right gets transformed onto it.
// The distance is configurable for now although I might just lock it to a given value.
// Where x^1 = a*x + b*y + tx, y^1 = c*x + d*y + ty
const SizeOpt *fastSize;
View view = { .camW = 640.0f, .camH = 480.0f, .rowH = 1.0f, .rightXf = { 1, 0, 0, 1, 0, 0 },
               .canvasX0 = 0.0f, .canvasX1 = 640.0f };

void applyXf(const Affine *m, float x, float y, float *ox, float *oy)
{
    *ox = m->a * x + m->b * y + m->tx;
    *oy = m->c * x + m->d * y + m->ty;
}

// Focal length in pixels at the current resolution
float focalPx(void)
{
    if (calOk && calFocalPx > 0.0f)
        return calFocalPx * view.camW / (float)cal.imageWidth;
    // Fallback to measureing against diagonal image.
    float full = isFast((int)view.camW, (int)view.camH) ? 480.0f : view.camH;
    float diag = sqrtf(view.camW * view.camW + full * full);
    return (diag * 0.5f) / tanf(aovDeg * 0.5f * PI_F / 180.0f);
}

// Given pixel shift between the cameras at a given distance
static float parallaxPx(float distMm)
{
    return focalPx() * baselineMm / distMm;
}

// Values come from autoalign file
static bool autoOn = false;
// Shift/offset at 640x480
static float autoDx640 = 0.0f;
static float autoDy640 = 0.0f;

// Horizontal shift
float currentShift(const Settings *s)
{
    float base = autoOn ? autoDx640 * view.camW / 640.0f : parallaxPx(DISTS[s->dist].mm);
    return base + (float)s->fineX;
}



// Use the measured shift from live alignment and leave fineX alone
void layoutApplyAlign(Settings *s, const AlignResult *r, float measuredW, bool live)
{
    if (!r->ok || measuredW <= 0.0f) return;
    float dx = r->dx * 640.0f / measuredW, dy = r->dy * view.rowH * 640.0f / measuredW;
    if (live && autoOn) {
        // Ease towards the new value so the seam doesn't jitter
        autoDx640 += (dx - autoDx640) * 0.35f;
        autoDy640 += (dy - autoDy640) * 0.35f;
    } else {
        autoDx640 = dx;
        autoDy640 = dy;
    }
    autoOn = true;
    if (!live) s->fineX = 0;
}

// Measure the shift between the cameras; msg gets the result line for the bottom screen
void layoutAutoAlign(Settings *s, const u16 *left, const u16 *right, char *msg, size_t msgSize)
{
    // Cam writes without the CPU catching, invalidate
    GSPGPU_InvalidateDataCache(left, (u32)view.camW * (u32)view.camH * 2);
    GSPGPU_InvalidateDataCache(right, (u32)view.camW * (u32)view.camH * 2);
    AlignResult r = runAutoAlign(left, right, (int)view.camW, (int)view.camH, focalPx(), baselineMm);
    snprintf(msg, msgSize, "%s", r.msg);
    layoutApplyAlign(s, &r, view.camW, false);
}



static void computeRightTransform(const Settings *s)
{
    float sc = 1.0f, rot = 0.0f, ty = 0.0f;
    if (calOk && s->calMode != 0) {
        float sign = (s->calMode == 2) ? -1.0f : 1.0f;
        float ratio = view.camW / (float)cal.imageWidth;        // calibration set at imagewidth
        if (cal.scale > 0.8f && cal.scale < 1.25f)
            sc = (sign > 0) ? cal.scale : 1.0f / cal.scale;
        rot = sign * cal.rotationZ * PI_F / 180.0f;
        ty = sign * cal.translationY * ratio;
    }
    // The horizontal placement instead gets set from the distance.
    // Auto alignment replaces calibration when used.
    if (autoOn) ty = autoDy640 * view.camW / 640.0f;
    float tx = currentShift(s);

 
    float cs = sc * cosf(rot), sn = sc * sinf(rot);
    float cx = view.camW * 0.5f, cy = view.camH * view.rowH * 0.5f;
    view.rightXf.a = cs;  view.rightXf.b = -sn;
    view.rightXf.c = sn;  view.rightXf.d = cs;
    // rotate/scale about the image centre, then shift
    view.rightXf.tx = cx - (cs * cx - sn * cy) + tx;
    view.rightXf.ty = cy - (sn * cx + cs * cy) + ty;
    // Into rows
    view.rightXf.b *= view.rowH;
    view.rightXf.c /= view.rowH;
    view.rightXf.ty /= view.rowH;
}

// Comp layouts
// wideScreen: the top screen is in 800px mode (pixels are half as wide)
void layoutCompute(const Settings *s, bool wideScreen)
{
    const SizeOpt *z = streamSize(s);
    view.camW = z->w;
    view.camH = z->h;
    view.rowH = isSquashed(z->w, z->h) ? 2.0f : 1.0f;
    computeRightTransform(s);
 
    view.canvasX0 = 0.0f;
    view.canvasX1 = view.camW;
    if (s->mode == MODE_DUAL) {
        // Set the Right edge of the right image to minimize gaps
        float xTop, xBot, yTmp;
        applyXf(&view.rightXf, view.camW, 0.0f, &xTop, &yTmp);
        applyXf(&view.rightXf, view.camW, view.camH, &xBot, &yTmp);
        float rightEdge = fminf(xTop, xBot);
        if (rightEdge > view.canvasX1) view.canvasX1 = rightEdge;
    } else if (s->mode == MODE_3D || s->mode ==  MODE_HFR) {
        // Properly shift and display image
        float xTL, xBL, xTR, xBR, yTmp;
        applyXf(&view.rightXf, 0.0f, 0.0f, &xTL, &yTmp);
        applyXf(&view.rightXf, 0.0f, view.camH, &xBL, &yTmp);
        applyXf(&view.rightXf, view.camW, 0.0f, &xTR, &yTmp);
        applyXf(&view.rightXf, view.camW, view.camH, &xBR, &yTmp);
        float l = fmaxf(xTL, xBL), r = fminf(xTR, xBR);
        if (l > 0.0f) view.canvasX0 = ceilf(l);
        if (r < view.camW) view.canvasX1 = floorf(r);
        if (view.canvasX1 - view.canvasX0 < 16.0f) { view.canvasX0 = 0.0f; view.canvasX1 = view.camW; }
    }
    // Halving width in 58fps can cause issues, so keep it even
    if (view.rowH > 1.0f && (int)(view.canvasX1 - view.canvasX0) & 1) view.canvasX1 -= 1.0f;
    float cw = view.canvasX1 - view.canvasX0, ch = view.camH * view.rowH;
    view.extPct = (cw - view.camW) / view.camW * 100.0f;

    // Allow for displaying in both modes without fuckery
    float px = wideScreen ? 2.0f : 1.0f;
    float physW, physH;
    if (cw * 240.0f >= ch * 400.0f) { physW = 400.0f; physH = 400.0f * ch / cw; }
    else { physH = 240.0f; physW = 240.0f * cw / ch; }
 
    view.ky = physH / view.camH;
    view.kx = physH / ch * px;
    view.dispW = physW * px;
    view.dispH = physH;
    view.originX = (400.0f * px - view.dispW) / 2.0f;
    view.originY = (TOP_H - view.dispH) / 2.0f;

}

// menu/info screen 
const CAMU_StereoCameraCalibrationData *layoutCalibration(void) { return calOk ? &cal : NULL; }
float layoutBaseLineMm(void) { return baselineMm; }
bool  layoutAutoOn(void) { return autoOn; }
void  layoutAutoOff(void) { autoOn = false; }
