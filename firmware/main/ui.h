// Status screen: LVGL 9 on the BSP display, landscape 1280x720.
#pragma once

#include "esp_err.h"

// Starts the display, builds the screen and a 1 s refresh timer. The screen
// reads the shared status (status.h) and power_get(); it never blocks on I/O.
esp_err_t ui_start(void);
