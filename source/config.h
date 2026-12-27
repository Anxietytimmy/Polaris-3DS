// Remembered settings: sdmc:/Polaris/settings.ini, only when "Remember settings" is on
#ifndef POLARIS_CONFIG_H
#define POLARIS_CONFIG_H

#include "settings.h"

#define CONFIG_PATH "sdmc:/Polaris/settings.ini"

// Loads the file into s if it exists 
bool configLoad(Settings *s, bool canWide);
// Write on exit
void configSave(const Settings *s);

#endif
