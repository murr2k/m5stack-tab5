// UI performance diagnostics (CONFIG_APP_PERF_TRACE). Logs once a second
// while the UI is busy: frames, render/flush/flush-wait times, touch read
// cost, LVGL timer lateness; and every 2 s per-task CPU use (needs FreeRTOS
// run-time stats). Compiles to nothing when the option is off.
#pragma once

#include "lvgl.h"
#include "sdkconfig.h"

#if CONFIG_APP_PERF_TRACE
// Call with the LVGL lock held, after the display and touch exist.
void perf_start(lv_display_t *disp, lv_indev_t *touch);
#else
static inline void perf_start(lv_display_t *disp, lv_indev_t *touch)
{
    (void)disp;
    (void)touch;
}
#endif
