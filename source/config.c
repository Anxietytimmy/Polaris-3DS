// Remembered settings
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include <sys/stat.h>
#include "config.h"
#include "photo.h"

enum { T_INT, T_U8, T_S8, T_BOOL };
typedef struct { const char *key; u8 type; u16 off; s16 min, max; } Field;

#define F(k, t, m, lo, hi) { k, t, (u16)offsetof(Settings, m), lo, hi }
static const Field FIELDS[] = {
    F("mode",        T_INT,  mode, 0, NUM_MODES - 1),
    F("camera",      T_INT,  cam, 0, NUM_CAMS - 1),
    F("resolution",  T_INT,  size, 0, NUM_SIZES - 1),
    F("framerate",   T_INT,  rate, 0, NUM_RATES - 1),
    F("whitebal",    T_INT,  wb, 0, NUM_WBS - 1),
    F("exposure",    T_INT,  exposure, -5, 5),
    F("distance",    T_INT,  dist, 0, NUM_DISTS - 1),
    F("finex",       T_INT,  fineX, -100, 100),
    F("calibration", T_INT,  calMode, 0, 2),
    F("wide",        T_BOOL, wide, 0, 1),
    F("autoexp",     T_BOOL, autoExp, 0, 1),
    F("noise",       T_BOOL, noise, 0, 1),
    F("swaplr",      T_BOOL, swapLR, 0, 1),
    F("png",         T_BOOL, png, 0, 1),
    F("jpgquality",  T_U8,   jpgQuality, JPG_Q_MIN, JPG_Q_MAX),
    F("lowlight",    T_INT,  stack, 0, NUM_STACKS - 1),
    F("shutter",     T_BOOL, shutter, 0, 1),
    F("alignonshot", T_BOOL, alignOnShot, 0, 1),
    F("livealign",   T_BOOL, liveAlign, 0, 1),
    F("saveram",     T_U8,   saveRam, 0, 1),
    F("color",       T_U8,   post.color, 0, NUM_COLORS - 1),
    F("denoise",     T_U8,   post.denoise, 0, 3),
    F("sharpen",     T_U8,   post.sharpen, 0, 3),
    F("dither",      T_U8,   post.dither, 0, NUM_DITHERS - 1),
    F("contrast",    T_S8,   post.contrast, -3, 3),
    F("saturation",  T_S8,   post.sat, -3, 3),
    F("raw",         T_BOOL, raw, 0, 1),
    F("fbside",      T_BOOL, fbSide, 0, 1),
    F("gifhalf",     T_BOOL, gifHalf, 0, 1),
    F("gifclear",    T_U8,   gifClear, 0, NUM_CLEARS - 1),
    F("gif60",       T_U8,   gif60, 0, NUM_GIF60 - 1),
    F("irled",       T_BOOL, irLed, 0, 1),
    F("hfralign",    T_BOOL, hfrAlign, 0, 1),
    F("livegif",     T_BOOL, liveGif, 0, 1),
    F("recpack",     T_BOOL, recPack, 0, 1),
    F("monitor",     T_BOOL, monitor, 0, 1),
    F("night",       T_BOOL, night, 0, 1),
    F("autobright",  T_BOOL, fastLight, 0, 1),
    F("speed",       T_U8,   speed, 0, NUM_SPEEDS - 1),
    F("iso",         T_U8,   iso, 0, NUM_ISOS - 1),
    F("video",       T_BOOL, video, 0, 1),
};
#undef F
#define NUM_FIELDS (int)(sizeof FIELDS / sizeof FIELDS[0])

static int getField(const Settings *s, const Field *f)
{
    const u8 *p = (const u8 *)s + f->off;
    switch (f->type) {
    case T_INT: return *(const int *)p;
    case T_U8: return *p;
    case T_S8: return *(const s8 *)p;
    default: return *(const bool *)p ? 1 : 0;
    }
}

static void setField(Settings *s, const Field *f, int v)
{
    u8 *p = (u8 *)s + f->off;
    switch (f->type) {
    case T_INT: *(int *)p = v; break;
    case T_U8: *p = (u8)v; break;
    case T_S8: *(s8 *)p = (s8)v; break;
    default: *(bool *)p = v != 0; break;
    }
}

// Whole decimal number
static bool parseInt(const char *t, int *out)
{
    char *end;
    long v = strtol(t, &end, 10);
    if (end == t) return false;
    while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n') end++;
    if (*end) return false;
    *out = (int)v;
    return true;
}

static char *trim(char *t)
{
    while (*t == ' ' || *t == '\t') t++;
    char *e = t + strlen(t);
    while (e > t && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) *--e = '\0';
    return t;
}

bool configLoad(Settings *s, bool canWide)
{
    FILE *f = fopen(CONFIG_PATH, "r");
    if (!f) return false;
    // Read into a copy, used only if the file says remember=1
    Settings t = *s;
    bool remember = false;
    char line[96];
    while (fgets(line, sizeof line, f)) {
        char *k = trim(line);
        if (!*k || *k == ';' || *k == '#' || *k == '[') continue;
        char *eq = strchr(k, '=');
        if (!eq) continue;
        *eq = '\0';
        char *v = trim(eq + 1);
        k = trim(k);
        int n;
        if (!parseInt(v, &n)) continue;
        if (!strcmp(k, "remember")) { remember = n != 0; continue; }
        // Before 1/4000 and 1/8000
        if (!strcmp(k, "shutterspeed")) { k = "speed"; if (n > 0) n += 2; }
        for (int i = 0; i < NUM_FIELDS; i++)
            if (!strcmp(k, FIELDS[i].key)) {
                if (n >= FIELDS[i].min && n <= FIELDS[i].max) setField(&t, &FIELDS[i], n);
                break;
            }
    }
    fclose(f);
    if (!remember) return false;
    // Handle  2DS
    t.fineX &= ~1;
    // Changed to a test mode instead
    if (t.mode == MODE_ALIGN) t.mode = MODE_DUAL;   
    if (!canWide) t.wide = false;
    t.remember = true;
    *s = t;
    return true;
}

void configSave(const Settings *s)
{
    if (!s->remember) {
        remove(CONFIG_PATH);
        return;
    }
    mkdir(PHOTO_DIR, 0777);
    const char *tmp = CONFIG_PATH ".tmp";
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "; Polaris settings, saved on exit while \"Remember settings\" is on\nremember=1\n");
    for (int i = 0; i < NUM_FIELDS; i++) fprintf(f, "%s=%d\n", FIELDS[i].key, getField(s, &FIELDS[i]));
    bool ok = fflush(f) == 0;
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(tmp); return; }
    remove(CONFIG_PATH);
    rename(tmp, CONFIG_PATH);
}
