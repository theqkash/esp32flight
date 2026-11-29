#pragma once

#include <stdbool.h>

/* Open the full-screen settings overlay (call from LVGL context). Saving
 * persists to NVS and restarts the device to apply cleanly. */
void ui_settings_open(void);
void ui_settings_show_tab(int idx);
bool ui_settings_is_open(void);
