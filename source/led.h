#ifndef POLARIS_LED_H
#define POLARIS_LED_H

#include <3ds.h>

// should have stayed
// were there signs
// I ignored

typedef enum {
    LEDST_IDLE,
    LEDST_RECORDING,
    LEDST_STACKING,
    LEDST_SAVING,
} LedState;

typedef enum {
    LEDEV_SAVED,
    LEDEV_FAILED,
} LedEvent;

void ledInit(void);
void ledExit(void);
void ledSetState(LedState st);
void ledEvent(LedEvent ev);
// Battery charge
int ledBattery(void); 

#endif
