#ifndef SHUNYA_WAVESHARE_PANEL_H
#define SHUNYA_WAVESHARE_PANEL_H

#include <stdbool.h>

bool wavesharePanelBegin();
bool waveshareLvglLock(int timeout_ms);
void waveshareLvglUnlock();
/* The backlight is a switch on the CH422G expander: on or off only. */
bool waveshareBacklight(bool on);

#endif
