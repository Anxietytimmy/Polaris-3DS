#include <3ds.h>
#include <citro2d.h>
#include <stdio.h>
#include <string.h>
#include "settings.h"
#include "ui.h"
#include "camregs.h"
#include "thumbs.h"
#include "irled.h"
#include "render.h"

// Element sizes
#define SCR_W 320
#define SCR_H 240
#define TAB_H 24
#define ROW_Y0 30
#define ROW_STEP 30
#define ROW_H 26
#define MAX_ROWS 7
#define BTN_Y 206
#define BTN_H 28
#define GRID_X0 8
#define GRID_Y0 28
#define CELL_W 76
#define CELL_H 54
#define CELL_PAD_X 6
#define CELL_PAD_Y 3
#define STATUS_Y 190
#define INFO_Y 80
#define INFO_LINE_H 13
#define INFO_ROWS 9
#define INFO_COL_W 145


// UI colors
#define COL_ROW C2D_Color32(0x1A, 0x1A, 0x1C, 0xFF)
#define COL_BTN C2D_Color32(0x2C, 0x2C, 0x2E, 0xFF)
#define COL_PRIMARY C2D_Color32(0xFF, 0x00, 0x00, 0xFF)
#define COL_FOCUS C2D_Color32(0x37, 0x8A, 0xDD, 0xFF)
#define COL_TEXT C2D_Color32(0xF2, 0xF2, 0xF2, 0xFF)
#define COL_DIM C2D_Color32(0x8E, 0x8E, 0x93, 0xFF)
#define COL_ON_BG C2D_Color32(0x0C, 0x44, 0x7C, 0xFF)
#define COL_ON_TEXT C2D_Color32(0xB5, 0xD4, 0xF4, 0xFF)
#define COL_GALLERY C2D_Color32(0x2E, 0x9E, 0x4F, 0xFF)
#define COL_GIF C2D_Color32(0x23, 0x6B, 0xD4, 0xFF)


// Settings tab, because some things are just clutter
enum { SUB_SAVING = NUM_TABS, SUB_GIF, SUB_DISPLAY, SUB_DUAL, NUM_PAGES };
static const char *const TAB_NAMES[NUM_PAGES] = { "Camera", "Photo", "Post", "Info", "Saving", "Record", "Display", "Dual/3D" };
#define TAB_MAX (MAX_ROWS + 3)   // some are never shown together
static const int TAB_ITEMS[NUM_PAGES][TAB_MAX] = {
    { M_MODE, M_CAM, M_SIZE, M_RATE, M_IRLED, -1 },
    { M_AE, M_FASTLIGHT, M_EXP, M_SPEED, M_ISO, M_WB, M_NOISE, M_NIGHT, M_STACK, M_CLEARRAM },
    { M_PCOLOR, M_PDENOISE, M_PSHARP, M_PCONTRAST, M_PSAT, M_PDITHER, -1 },
    { -1, -1, -1, -1, -1, -1, -1 },
    { M_SAVERAM, M_FMT, M_JPGQ, M_RAW, M_SHUTTER, M_REMEMBER, -1 },
    { M_RECORD, M_LIVEGIF, M_RECPACK, M_GIFSIZE, M_GIF60, M_GIFCLEAR, M_HFRALIGN, -1 },
    { M_WIDE, M_FBVIEW, M_MONITOR, -1, -1, -1, -1 },
    // Distance and Fine X last, the test can make them appear
    { M_CAL, M_SWAP, M_SHOTALIGN, M_LIVEALIGN, M_ALIGNTEST, M_DIST, M_FINEX, -1 },
};
static bool inSub(int t) { return t >= NUM_TABS; }

// Row spacing
static int rowStep(int t, int rows) { return rows > 6 || t == TAB_INFO ? 24 : rows > 5 ? 25 : ROW_STEP; }
static int rowH(int t, int rows) { return rows > 6 || t == TAB_INFO ? 21 : rows > 5 ? 22 : ROW_H; }


static UiValueFn valueFn;
static C2D_TextBuf textBuf;
static C2D_TextBuf measureBuf;
static int tab = TAB_CAMERA;
static int focus = 0;           
static int infoPage = 0;
static int lastSub = SUB_SAVING;
static int tabBeforeCal = TAB_CAMERA;
static bool dirty = true;
static char infoText[640], galText[320];
static char galStatus[64];
static int galTab = GTAB_PHOTOS;
static const char *const GTAB_NAMES[NUM_GTABS] = { "Photos", "RAM", "Info" };
static int galSave = 0;
static bool recording = false;

static const int GBTN3_X[3] = { 6, 102, 224 }, GBTN3_W[3] = { 90, 116, 90 };
static const int GBTN4_X[4] = { 6, 60, 174, 266 }, GBTN4_W[4] = { 48, 108, 86, 48 };


// Save prompt
#define PROMPT_X 16
#define PROMPT_Y 52
#define PROMPT_W (SCR_W - 32)
#define PROMPT_H 128
#define PROMPT_BTN_H 28
#define PROMPT_BTN_Y (PROMPT_Y + PROMPT_H - PROMPT_BTN_H - 8)
static int promptId = 0, promptN = 0, promptFocus = 0;
static char promptMsg[160];
static char promptOpt[3][24];

// Info page
static const char *const INFO_NAMES[NUM_INFO] = { "Stats", "Saving", "Calibration", "HFR timing" };
static int infoPages(const Settings *s) { return s->mode == MODE_HFR ? NUM_INFO : INFO_HFR; }


// Change visible tabs depending on settings state or not
static int visibleTabs(int *list)
{
    int n = 0, t0 = inSub(tab) ? NUM_TABS : 0, t1 = inSub(tab) ? NUM_PAGES : NUM_TABS;
    for (int t = t0; t < t1; t++) list[n++] = t;
    return n;
}

// Bar cells
static int barCells(int nv) { return inSub(tab) ? nv + 1 : nv; }

// Replace exposure bias and night mode with shutter/iso
static bool camModes(const Settings *s) { return (s->mode == MODE_SINGLE || s->mode == MODE_DUAL || s->mode == MODE_3D) && camRegsReady(); }
static bool canManual(const Settings *s) { return (!s->autoExp || (s->rate >= RATE_FAST && !s->fastLight)) && camModes(s); }

// Leave out rows which don't work on other models
// Only show DUAL settings if we are actually in DUAL, insane concept
static bool rowShown(const Settings *s, int item)
{
    if (item == M_IRLED) return irledSupported();
    if (item == M_WIDE) return renderCanWide();
    if (item == M_JPGQ) return !s->png;
    if (item == M_SPEED || item == M_ISO) return canManual(s);
    if (item == M_FASTLIGHT) return s->autoExp && s->rate >= RATE_FAST && camModes(s);
    if (item == M_STACK) return s->rate < RATE_FAST || !camModes(s);
    if (item == M_EXP || item == M_NIGHT) return !canManual(s);
    if (item == M_DIST || item == M_FINEX) return isStereo(s) || s->mode == MODE_HFR;
    return true;
}

static int rowItem(const Settings *s, int t, int r)
{
    for (int i = 0; i < TAB_MAX && TAB_ITEMS[t][i] >= 0; i++)
        if (rowShown(s, TAB_ITEMS[t][i]) && r-- == 0) return TAB_ITEMS[t][i];
    return -1;
}

// Show info tab and sub menus
enum { INFO_ROW_VIEW, INFO_ROW_SETTINGS };
static int rowCount(const Settings *s, int t)
{
    if (t == TAB_INFO) return 2;
    int n = 0;
    for (int i = 0; i < TAB_MAX && TAB_ITEMS[t][i] >= 0; i++) if (rowShown(s, TAB_ITEMS[t][i])) n++;
    return n;
}

static void openSub(bool open)
{
    if (open) { tab = lastSub; focus = 0; }
    else { if (inSub(tab)) lastSub = tab; tab = TAB_INFO; focus = INFO_ROW_SETTINGS; }
    dirty = true;
}

static void fixState(const Settings *s)
{
    int rows = rowCount(s, tab);
    if (focus >= rows) focus = rows - 1;
    if (focus < -1) focus = -1;
    if (infoPage >= infoPages(s)) infoPage = 0;
}

static bool inRect(int px, int py, int x, int y, int w, int h)
{
    return px >= x && px < x + w && py >= y && py < y + h;
}

// Whatever we print here shrinks to fit bottom screen
static void text(const char *str, float x, float y, float scale, u32 col, int align, float maxW)
{
    if (!str || !str[0]) return;
    C2D_Text t;
    C2D_TextParse(&t, textBuf, str);
    C2D_TextOptimize(&t);
    float w, h;
    C2D_TextGetDimensions(&t, scale, scale, &w, &h);
    if (maxW > 0 && w > maxW) { scale *= maxW / w; w = maxW; }
    if (align == 1) x -= w * 0.5f;
    else if (align == 2) x -= w;
    C2D_DrawText(&t, C2D_WithColor, x, y, 0.5f, scale, scale, col);
}

static void roundRect(float x, float y, float w, float h, float r, u32 col)
{
    C2D_DrawRectSolid(x + r, y, 0.5f, w - 2 * r, h, col);
    C2D_DrawRectSolid(x, y + r, 0.5f, r, h - 2 * r, col);
    C2D_DrawRectSolid(x + w - r, y + r, 0.5f, r, h - 2 * r, col);
    C2D_DrawCircleSolid(x + r, y + r, 0.5f, r, col);
    C2D_DrawCircleSolid(x + w - r, y + r, 0.5f, r, col);
    C2D_DrawCircleSolid(x + r, y + h - r, 0.5f, r, col);
    C2D_DrawCircleSolid(x + w - r, y + h - r, 0.5f, r, col);
}

static void outline(float x, float y, float w, float h, u32 col)
{
    C2D_DrawRectSolid(x, y, 0.5f, w, 1.5f, col);
    C2D_DrawRectSolid(x, y + h - 1.5f, 0.5f, w, 1.5f, col);
    C2D_DrawRectSolid(x, y, 0.5f, 1.5f, h, col);
    C2D_DrawRectSolid(x + w - 1.5f, y, 0.5f, 1.5f, h, col);
}

static void arrow(float cx, float cy, int dir, u32 col)
{
    C2D_DrawTriangle(cx + 4 * dir, cy, col, cx - 4 * dir, cy - 5, col, cx - 4 * dir, cy + 5, col, 0.5f);
}

static void button(float x, float w, const char *label, u32 bg, u32 fg)
{
    roundRect(x, BTN_Y, w, BTN_H, 5, bg);
    text(label, x + w * 0.5f, BTN_Y + 7, 0.5f, fg, 1, w - 8);
}


static const int BTN_X[3] = { 6, 102, 224 };
static const int BTN_W[3] = { 90, 116, 90 };

void uiInit(UiValueFn valueText)
{
    valueFn = valueText;
    textBuf = C2D_TextBufNew(2048);
    measureBuf = C2D_TextBufNew(128);
    dirty = true;
}

void uiExit(void)
{
    if (textBuf) C2D_TextBufDelete(textBuf);
    textBuf = NULL;
    if (measureBuf) C2D_TextBufDelete(measureBuf);
    measureBuf = NULL;
}

int  uiInfoPage(void) { return infoPage; }
bool uiInSettings(void) { return inSub(tab); }
void uiInvalidate(void) { dirty = true; }
bool uiNeedsDraw(void) { return dirty; }

void uiToggleCalibration(void)
{
    if (inSub(tab)) lastSub = tab;
    if (tab == TAB_INFO && infoPage == INFO_CAL) { tab = tabBeforeCal; infoPage = INFO_STATS; }
    else { if (tab != TAB_INFO) tabBeforeCal = tab; tab = TAB_INFO; infoPage = INFO_CAL; }
    focus = 0;
    dirty = true;
}

static void setText(char *dst, size_t n, const char *src)
{
    if (!src) src = "";
    if (strncmp(dst, src, n - 1) == 0) return;
    snprintf(dst, n, "%s", src);
    dirty = true;
}

void uiSetInfo(const char *t)
{
    if (strncmp(infoText, t ? t : "", sizeof infoText - 1) == 0) return;
    snprintf(infoText, sizeof infoText, "%s", t ? t : "");
    if (tab == TAB_INFO) dirty = true;   // only visible on the Info tab
}

void uiSetGallery(const char *t) { setText(galText, sizeof galText, t); }
void uiSetGalleryStatus(const char *t) { setText(galStatus, sizeof galStatus, t); }
int  uiGalleryTab(void) { return galTab; }
void uiSetGalleryTab(int t) { if (t >= 0 && t < NUM_GTABS && t != galTab) { galTab = t; dirty = true; } }
void uiSetGallerySave(int st) { if (st != galSave) { galSave = st; dirty = true; } }
void uiSetRecording(bool on) { if (on != recording) { recording = on; dirty = true; } }

void uiPromptOpen(int id, const char *msg, const char *const *choices, int n, int sel)
{
    if (n > 3) n = 3;
    promptId = id;
    promptN = n;
    promptFocus = sel >= 0 && sel < n ? sel : 0;
    snprintf(promptMsg, sizeof promptMsg, "%s", msg);
    for (int i = 0; i < n; i++) snprintf(promptOpt[i], sizeof promptOpt[i], "%s", choices[i]);
    dirty = true;
}
void uiPromptClose(void) { if (promptId) { promptId = 0; dirty = true; } }
int  uiPromptId(void) { return promptId; }

// Choices along prompt 
static void promptBtn(int i, int *x, int *w)
{
    int inner = PROMPT_W - 16, gap = 8;
    *w = (inner - gap * (promptN - 1)) / promptN;
    *x = PROMPT_X + 8 + i * (*w + gap);
}

// Top left of thumbnail
static void cellPos(int i, float *x, float *y)
{
    *x = GRID_X0 + (i % THUMB_COLS) * CELL_W + CELL_PAD_X;
    *y = GRID_Y0 + (i / THUMB_COLS) * CELL_H + CELL_PAD_Y;
}

// JPG quality slider, the only row that reacts to holding and not just presses
#define SLIDE_X 172
#define SLIDE_W 96
#define SLIDE_DELAY 400   // ms held before the d-pad repeats
#define SLIDE_REPEAT 60
static bool sliding = false;
static u64 slideNext = 0;

static UiAction slideTo(const Settings *s, int px)
{
    const int range = JPG_Q_MAX - JPG_Q_MIN;
    int q = JPG_Q_MIN + (clampi(px - SLIDE_X, 0, SLIDE_W) * range + SLIDE_W / 2) / SLIDE_W;
    UiAction a = { UI_NONE, 0, 0 };
    if (q == s->jpgQuality) return a;
    dirty = true;
    a.kind = UI_CHANGE; a.item = M_JPGQ; a.dir = q - s->jpgQuality;
    return a;
}

static UiAction slideHeld(const Settings *s)
{
    UiAction a = { UI_NONE, 0, 0 };
    u32 held = hidKeysHeld();
    if (!(held & KEY_TOUCH)) sliding = false;
    if (tab != SUB_SAVING || !rowShown(s, M_JPGQ)) { sliding = false; return a; }
    if (sliding) {
        touchPosition tp;
        hidTouchRead(&tp);
        return slideTo(s, tp.px);
    }
    int dir = (held & KEY_RIGHT) ? +1 : (held & KEY_LEFT) ? -1 : 0;
    if (!dir || focus < 0 || rowItem(s, tab, focus) != M_JPGQ) return a;
    u64 now = osGetTime();
    if (now < slideNext) return a;
    slideNext = now + SLIDE_REPEAT;
    dirty = true;
    a.kind = UI_CHANGE; a.item = M_JPGQ; a.dir = dir;
    return a;
}

UiAction uiCameraInput(const Settings *s, u32 kDown)
{
    UiAction a = { UI_NONE, 0, 0 };
    if (!kDown) return slideHeld(s);
    sliding = false;
    slideNext = osGetTime() + SLIDE_DELAY;
    fixState(s);
    int vis[NUM_PAGES], nv = visibleTabs(vis);
    int rows = rowCount(s, tab);

    if ((kDown & KEY_B) && inSub(tab) && s->mode == MODE_ALIGN) { a.kind = UI_TEST_END; return a; }
    if ((kDown & KEY_B) && inSub(tab)) { openSub(false); a.kind = UI_MENU_BACK; return a; }

    // All of this just for touch lmfao
    if (kDown & KEY_TOUCH) {
        touchPosition tp;
        hidTouchRead(&tp);
        int px = tp.px, py = tp.py;
        dirty = true;
        if (py < TAB_H) {
            int cells = barCells(nv), i = px * cells / SCR_W - (cells - nv);
            if (i < 0) openSub(false);   // Back
            else if (i >= 0 && i < nv) { tab = vis[i]; focus = 0; }
            return a;
        }
        for (int i = 0; i < 3; i++)
            if (inRect(px, py, BTN_X[i], BTN_Y, BTN_W[i], BTN_H)) {
                a.kind = i == 0 ? UI_GALLERY : i == 1 ? UI_PHOTO : UI_GIF;
                return a;
            }
        for (int r = 0; r < rows; r++) {
            int y = ROW_Y0 + r * rowStep(tab, rows);
            if (!inRect(px, py, 6, y, SCR_W - 12, rowH(tab, rows))) continue;
            focus = r;
            if (tab == TAB_INFO) {
                if (r == INFO_ROW_SETTINGS) openSub(true);
                else infoPage = (infoPage + 1) % infoPages(s);
                return a;
            }
            int item = rowItem(s, tab, r);
            if (item == M_JPGQ) {
                if (px < SLIDE_X - 10) return a;
                sliding = true;   // follow intput
                return slideTo(s, px);
            }
            char val[48];
            valueFn(s, item, val, sizeof val);
            bool onOff = !strncmp(val, "On", 2) || !strcmp(val, "Off");
            if (!onOff && px < 168) return a;
            a.kind = UI_CHANGE; a.item = item; a.dir = (!onOff && px < 214) ? -1 : +1;
            return a;
        }
        return a;
    }

    if (kDown & KEY_UP)   { if (focus > -1) focus--; dirty = true; }
    if (kDown & KEY_DOWN) { if (focus < rows - 1) focus++; dirty = true; }
    int dir = (kDown & KEY_RIGHT) ? +1 : (kDown & KEY_LEFT) ? -1 : 0;
    if (dir) {
        dirty = true;
        if (focus < 0) {   
            int cur = 0;
            for (int i = 0; i < nv; i++) if (vis[i] == tab) cur = i;
            tab = vis[wrap(cur + dir, nv)];
        } else if (tab == TAB_INFO) {
            if (focus == INFO_ROW_SETTINGS) { if (dir > 0) openSub(true); }
            else infoPage = wrap(infoPage + dir, infoPages(s));
        } else {
            a.kind = UI_CHANGE; a.item = rowItem(s, tab, focus); a.dir = dir;
        }
    }
    return a;
}


UiAction uiGalleryInput(u32 kDown)
{
    UiAction a = { UI_NONE, 0, 0 };
    if (promptId) {
        if (kDown & KEY_LEFT)  { promptFocus = promptFocus > 0 ? promptFocus - 1 : promptN - 1; dirty = true; }
        if (kDown & KEY_RIGHT) { promptFocus = promptFocus + 1 < promptN ? promptFocus + 1 : 0; dirty = true; }
        if (kDown & KEY_A) { a.kind = UI_PROMPT; a.item = promptFocus; return a; }
        if (kDown & KEY_B) { a.kind = UI_PROMPT; a.item = -1; return a; }
        if (kDown & KEY_TOUCH) {
            touchPosition tp;
            hidTouchRead(&tp);
            for (int i = 0; i < promptN; i++) {
                int x, w;
                promptBtn(i, &x, &w);
                if (inRect(tp.px, tp.py, x, PROMPT_BTN_Y, w, PROMPT_BTN_H)) { a.kind = UI_PROMPT; a.item = i; return a; }
            }
        }
        return a;
    }
    if (!(kDown & KEY_TOUCH)) return a;
    touchPosition tp;
    hidTouchRead(&tp);
    if (tp.py < TAB_H) {
        int i = tp.px * NUM_GTABS / SCR_W;
        if (i >= 0 && i < NUM_GTABS) { a.kind = UI_GAL_TAB; a.item = i; }
        return a;
    }
    if (galSave) {
        static const UiKind KIND4[4] = { UI_GAL_PREV, UI_GALLERY, UI_GAL_SAVE, UI_GAL_NEXT };
        for (int i = 0; i < 4; i++)
            if (inRect(tp.px, tp.py, GBTN4_X[i], BTN_Y, GBTN4_W[i], BTN_H)) {
                if (KIND4[i] == UI_GAL_SAVE && galSave != 1) return a;   // greyed out
                a.kind = KIND4[i];
                return a;
            }
    } else {
        for (int i = 0; i < 3; i++)
            if (inRect(tp.px, tp.py, GBTN3_X[i], BTN_Y, GBTN3_W[i], BTN_H)) {
                a.kind = i == 0 ? UI_GAL_PREV : i == 1 ? UI_GALLERY : UI_GAL_NEXT;
                return a;
            }
    }
    // Tap a thumbnail
    if (galTab != GTAB_INFO)
        for (int i = 0; i < THUMB_PAGE; i++) {
            float x, y;
            cellPos(i, &x, &y);
            if (inRect(tp.px, tp.py, (int)x - 4, (int)y - 3, THUMB_W + 8, THUMB_H + 6)) { a.kind = UI_GAL_PICK; a.item = i; return a; }
        }
    return a;
}

static void drawLines(const char *src, float x, float y, float lineH, float scale, u32 col, int maxLines, float maxW)
{
    char line[64];
    int n = 0;
    while (*src && n < maxLines) {
        const char *nl = strchr(src, '\n');
        size_t len = nl ? (size_t)(nl - src) : strlen(src);
        if (len >= sizeof line) len = sizeof line - 1;
        memcpy(line, src, len);
        line[len] = '\0';
        text(line, x, y + n * lineH, scale, col, 0, maxW);
        n++;
        src += len;
        if (*src == '\n') src++;
    }
}

static float textWidth(const char *str, float scale)
{
    if(!measureBuf || !str[0]) return 0.0f;
    C2D_Text t;
    C2D_TextBufClear(measureBuf);
    C2D_TextParse(&t, measureBuf, str);
    float w, h;
    C2D_TextGetDimensions(&t, scale, scale, &w, &h);
    return w;
}

static int wrapText(const char *src, float scale, float maxW, char out[][64], int maxOut)
{
    int n = 0;
    while (*src && n < maxOut) {
        const char *nl = strchr(src, '\n');
        size_t len = nl ? (size_t)(nl - src) : strlen(src);
        char line[128];
        size_t keep = len < sizeof line - 1 ? len : sizeof line - 1;
        memcpy(line, src, keep);
        line[keep] = '\0';
        src += len;
        if (*src == '\n') src++;

        const char *p = line;
        const char *ind = "";
        while (n < maxOut) {
            char piece[136];
            snprintf(piece, sizeof piece, "%s%s", ind, p);
            if (textWidth(piece, scale) <= maxW) { snprintf(out[n++], 64, "%.63s", piece); break; }
            // Max word size
            size_t cut = 0, firstSpace = 0, plen = strlen(p);
            for (size_t i = 1; i < plen; i++) {
                if (p[i] != ' ') continue;
                if (!firstSpace) firstSpace = i;
                snprintf(piece, sizeof piece, "%s%.*s", ind, (int)i, p);
                if (textWidth(piece, scale) <= maxW) cut = i;
                else break;
            }
            if (!cut) cut = firstSpace;
            if (!cut) { snprintf(piece, sizeof piece, "%s%s", ind, p); snprintf(out[n++], 64, "%.63s", piece); break; }
            snprintf(piece, sizeof piece, "%s%.*s", ind, (int)cut, p);
            snprintf(out[n++], 64, "%.63s", piece);
            p += cut;
            while (*p == ' ') p++;
            if (!*p) break;
            ind = "  ";
        }
    }
    return n;
}

void uiDrawCamera(const Settings *s)
{
    dirty = false;
    fixState(s);
    C2D_TextBufClear(textBuf);
    int vis[NUM_PAGES], nv = visibleTabs(vis);

    // Tab bar
    int cells = barCells(nv), c0 = cells - nv;
    float tw = (float)SCR_W / cells;
    if (c0) {
        arrow(tw * 0.5f - 18, TAB_H * 0.5f - 1, -1, COL_DIM);
        text("Back", tw * 0.5f + 6, 5, 0.45f, COL_DIM, 1, tw - 22);
    }
    for (int i = 0; i < nv; i++) {
        bool sel = vis[i] == tab;
        float x = tw * (i + c0);
        text(TAB_NAMES[vis[i]], x + tw * 0.5f, 5, 0.45f, sel ? COL_TEXT : COL_DIM, 1, tw - 4);
        if (sel) C2D_DrawRectSolid(x + 6, TAB_H - 3, 0.5f, tw - 12, 2, focus < 0 ? COL_TEXT : COL_FOCUS);
    }

    // Rows
    char val[48];
    int rows = rowCount(s, tab);
    int rh = rowH(tab, rows);
    for (int r = 0; r < rows; r++) {
        float y = ROW_Y0 + r * rowStep(tab, rows);
        float ty = y + (rh - 14) * 0.5f;   // text top
        roundRect(6, y, SCR_W - 12, rh, 5, COL_ROW);
        if (r == focus) outline(6, y, SCR_W - 12, rh, COL_FOCUS);
        if (tab == TAB_INFO && r == INFO_ROW_SETTINGS) {
            // Opens the sub menu: just an arrow to go in
            text("Settings", 14, ty, 0.5f, COL_DIM, 0, 150);
            text("Saving, Record, Display, 3D", 290, ty, 0.42f, COL_DIM, 2, 150);
            arrow(304, y + rh * 0.5f, +1, COL_DIM);
            continue;
        }
        if (tab == TAB_INFO) {
            text("View", 14, ty, 0.5f, COL_DIM, 0, 150);
            snprintf(val, sizeof val, "%s", INFO_NAMES[infoPage < NUM_INFO ? infoPage : 0]);
        } else {
            int item = rowItem(s, tab, r);
            if (item == M_JPGQ) {
                float cy = y + rh * 0.5f, fill = (float)SLIDE_W * (s->jpgQuality - JPG_Q_MIN) / (JPG_Q_MAX - JPG_Q_MIN);
                text(MENU_LABELS[item], 14, ty, 0.5f, COL_DIM, 0, 150);
                C2D_DrawRectSolid(SLIDE_X, cy - 2, 0.5f, SLIDE_W, 4, COL_BTN);
                C2D_DrawRectSolid(SLIDE_X, cy - 2, 0.5f, fill, 4, COL_FOCUS);
                C2D_DrawCircleSolid(SLIDE_X + fill, cy, 0.5f, 6, COL_TEXT);
                valueFn(s, item, val, sizeof val);
                text(val, 306, ty, 0.5f, COL_TEXT, 2, 28);
                continue;
            }
            text(MENU_LABELS[item], 14, ty, 0.5f, COL_DIM, 0, 150);
            valueFn(s, item, val, sizeof val);
        }
        bool onOff = !strncmp(val, "On", 2) || !strcmp(val, "Off");
        if (onOff) {   // toggles get a pill instead of arrows
            bool on = val[1] == 'n';
            roundRect(SCR_W - 76, y + 4, 62, rh - 8, 4, on ? COL_ON_BG : COL_BTN);
            text(on ? "On" : "Off", SCR_W - 45, ty, 0.45f, on ? COL_ON_TEXT : COL_DIM, 1, 56);
        } else {
            arrow(182, y + rh * 0.5f, -1, COL_DIM);
            arrow(304, y + rh * 0.5f, +1, COL_DIM);
            text(val, 243, ty, 0.5f, COL_TEXT, 1, 100);
        }
    }


    // Info tab
    if (tab == TAB_INFO) {
        static char lines[2 * INFO_ROWS][64];
        int n = wrapText(infoText, 0.42f, SCR_W - 20, lines, INFO_ROWS + 1);
        if (n <= INFO_ROWS) {
            for (int i = 0; i < n; i++) text(lines[i], 10, INFO_Y + i * INFO_LINE_H, 0.42f, COL_TEXT, 0, SCR_W - 20);
        } else {
            n = wrapText(infoText, 0.42f, INFO_COL_W, lines, 2 * INFO_ROWS);
            for (int i = 0; i < n; i++)
                text(lines[i], i < INFO_ROWS ? 10 : 165, INFO_Y + (i % INFO_ROWS) * INFO_LINE_H, 0.42f, COL_TEXT, 0, INFO_COL_W);
        }
    } 

    // Buttons
    button(BTN_X[0], BTN_W[0], "Gallery", COL_GALLERY, COL_TEXT);
    button(BTN_X[1], BTN_W[1], "Take photo", COL_PRIMARY, COL_TEXT);
    button(BTN_X[2], BTN_W[2], videoMode(s) ? (recording ? "Stop video" : "Video") : recording ? "Stop GIF" : "GIF", COL_GIF, COL_TEXT);
}

// Get appropriate badge for thumbnail
static const char *badgeFor(const char *key)
{
    if (!strncmp(key, "rec:", 4)) return "REC";
    const char *dot = strrchr(key, '.');
    if (dot && (!strcmp(dot, ".gif") || !strcmp(dot, ".GIF"))) return "GIF";
    if (isStereoName(key)) return "3D";
    return NULL;
}


void uiDrawGallery(const char *const *keys, int n, int sel, int page, int pages)
{
    dirty = false;
    C2D_TextBufClear(textBuf);

    // Tab bar, same look as the camera menu
    float tw = (float)SCR_W / NUM_GTABS;
    for (int i = 0; i < NUM_GTABS; i++) {
        bool on = i == galTab;
        text(GTAB_NAMES[i], tw * i + tw * 0.5f, 5, 0.45f, on ? COL_TEXT : COL_DIM, 1, tw - 4);
        if (on) C2D_DrawRectSolid(tw * i + 6, TAB_H - 3, 0.5f, tw - 12, 2, COL_FOCUS);
    }

    if (galTab == GTAB_INFO) {
        drawLines(galText, 10, 32, 15, 0.45f, COL_TEXT, 10, SCR_W - 20);
        text("D-pad: select   L/R: page   X: 400/800px", SCR_W * 0.5f, STATUS_Y, 0.4f, COL_DIM, 1, SCR_W - 20);
    } else {
        for (int i = 0; i < n && i < THUMB_PAGE; i++) {
            float x, y;
            cellPos(i, &x, &y);
            C2D_Image img;
            if (thumbsCellImage(i, &img)) {
                C2D_DrawImageAt(img, x, y, 0.5f, NULL, 1.0f, 1.0f);
            } else {
                C2D_DrawRectSolid(x, y, 0.5f, THUMB_W, THUMB_H, COL_ROW);
                text(thumbsCellState(i) == 2 ? "?" : "...", x + THUMB_W * 0.5f, y + 16, 0.5f, COL_DIM, 1, THUMB_W);
            }
            const char *badge = badgeFor(keys[i]);
            if (badge) {
                float bw = (float)strlen(badge) * 6.0f + 4.0f;
                C2D_DrawRectSolid(x, y + THUMB_H - 10, 0.5f, bw, 10, C2D_Color32(0, 0, 0, 0xB0));
                text(badge, x + 2, y + THUMB_H - 10, 0.33f, COL_TEXT, 0, bw);
            }
            if (i == sel) outline(x - 3, y - 3, THUMB_W + 6, THUMB_H + 6, COL_FOCUS);
        }
        if (n == 0) text(galStatus, SCR_W * 0.5f, 100, 0.5f, COL_DIM, 1, SCR_W - 20);
        else {
            char pg[24] = "";   // room for any two ints
            if (pages > 1) snprintf(pg, sizeof pg, "%d/%d", page + 1, pages);
            text(galStatus, 10, STATUS_Y, 0.42f, COL_DIM, 0, SCR_W - 70);
            text(pg, SCR_W - 10, STATUS_Y, 0.42f, COL_DIM, 2, 56);
        }
    }

    if (galSave) {
        button(GBTN4_X[0], GBTN4_W[0], "<", COL_BTN, COL_TEXT);
        button(GBTN4_X[1], GBTN4_W[1], "Back to camera", COL_PRIMARY, COL_TEXT);
        button(GBTN4_X[2], GBTN4_W[2], galSave == 1 ? "Save..." : "Saving", COL_BTN, galSave == 1 ? COL_TEXT : COL_DIM);
        button(GBTN4_X[3], GBTN4_W[3], ">", COL_BTN, COL_TEXT);
    } else {
        button(GBTN3_X[0], GBTN3_W[0], "< Page", COL_BTN, COL_TEXT);
        button(GBTN3_X[1], GBTN3_W[1], "Back to camera", COL_PRIMARY, COL_TEXT);
        button(GBTN3_X[2], GBTN3_W[2], "Page >", COL_BTN, COL_TEXT);
    }

    // Prompt on top of everything: dim the screen, then the box and its choices
    if (promptId) {
        C2D_DrawRectSolid(0, 0, 0.5f, SCR_W, SCR_H, C2D_Color32(0, 0, 0, 0xB0));
        roundRect(PROMPT_X, PROMPT_Y, PROMPT_W, PROMPT_H, 6, COL_ROW);
        outline(PROMPT_X, PROMPT_Y, PROMPT_W, PROMPT_H, COL_BTN);
        drawLines(promptMsg, PROMPT_X + 10, PROMPT_Y + 10, 15, 0.48f, COL_TEXT, 5, PROMPT_W - 20);
        int by = PROMPT_BTN_Y;
        for (int i = 0; i < promptN; i++) {
            int x, w;
            promptBtn(i, &x, &w);
            roundRect(x, by, w, PROMPT_BTN_H, 5, i == promptFocus ? COL_ON_BG : COL_BTN);
            if (i == promptFocus) outline(x, by, w, PROMPT_BTN_H, COL_FOCUS);
            text(promptOpt[i], x + w * 0.5f, by + 7, 0.5f, i == promptFocus ? COL_ON_TEXT : COL_TEXT, 1, w - 8);
        }
    }
}
