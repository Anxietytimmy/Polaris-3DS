// Look man I love pure text UIs but it was so cluttered to the point of insanity
#ifndef POLARIS_UI_H
#define POLARIS_UI_H

#include <3ds.h>
#include "settings.h"

enum { TAB_CAMERA, TAB_PHOTO, TAB_POST, TAB_INFO, NUM_TABS };
enum { GTAB_PHOTOS, GTAB_RAM, GTAB_INFO, NUM_GTABS };
enum { INFO_STATS, INFO_SAVING, INFO_CAL, INFO_HFR, NUM_INFO };

typedef enum {
    UI_NONE,
    // Settings
    UI_CHANGE,   
    // Take photo    
    UI_PHOTO,
    // To/From gallery       
    UI_GALLERY,     
    UI_ALIGN,      
    UI_GIF, 
    UI_GAL_PREV,   
    UI_GAL_NEXT,
    UI_GAL_TAB,
    UI_GAL_PICK,   
    UI_GAL_SAVE,
    UI_PROMPT,
    // Handle submenu
    UI_MENU_BACK,
    // B in the alignment test
    UI_TEST_END,
} UiKind;

typedef struct { UiKind kind; int item, dir; } UiAction;

// Write values from valuetext
typedef void (*UiValueFn)(const Settings *s, int item, char *out, size_t n);

void uiInit(UiValueFn valueText);   // after renderInit()
void uiExit(void);

// input handling, touch+d-pad
UiAction uiCameraInput(const Settings *s, u32 kDown);
UiAction uiGalleryInput(u32 kDown);

// 0 = stats, 1 = calibration
int  uiInfoPage(void);         
// True in the tabs behind Info -> Settings
bool uiInSettings(void);
// Select     
void uiToggleCalibration(void);

void uiSetInfo(const char *text);  
void uiSetGallery(const char *text); 
void uiSetGalleryStatus(const char *line);
int uiGalleryTab(void);
void uiSetGalleryTab(int tab);
void uiSetGallerySave(int state);
void uiSetRecording(bool on);

void uiPromptOpen(int id, const char *msg, const char *const *choices, int n, int focus);
void uiPromptClose(void);
int  uiPromptId(void); 

void uiInvalidate(void);            // redraw on the next frame
bool uiNeedsDraw(void);

void uiDrawCamera(const Settings *s);
void uiDrawGallery(const char *const *keys, int n, int sel, int page, int pages);


#endif
