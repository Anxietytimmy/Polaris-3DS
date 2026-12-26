// Remembered settings: sdmc:/Polaris/settings.ini, only when "Remember settings" is on
#ifndef POLARIS_CONFIG_H
#define POLARIS_CONFIG_H

#include "settings.h"

#define CONFIG_PATH "sdmc:/Polaris/settings.ini"

// Loads the file into s if it exists and was saved with remember on. Values out of range are ignored
// (the default stays). canWide: 800px allowed on this model
bool configLoad(Settings *s, bool canWide);
// On exit: writes the file when s->remember is on, removes it when off
void configSave(const Settings *s);

#endif
